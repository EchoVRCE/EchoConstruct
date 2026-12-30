# Playbook: spatial placement

Coordinates, rotations and the spatial reads. Ask `space` instead of guessing a height or a free spot.

## Conventions
- Y is up; units are metres; the world is right-handed.
- yaw 0 looks down +Z; positive yaw turns toward +X.
- Rotations: `yaw` alone, Euler degrees in YXZ order, or a quaternion `{x,y,z,w}`.
- Transforms are world-space. Reparenting moves nothing.
- Avoid negative scale: use `mirror` instead.
- Echo arenas are zero-G: floor, wall and ceiling are orientations relative to +Y.
`ec_status` returns the same conventions line the server instructions carry.

## Scale references (stock data)
The arena rows are that map's; any other map: `space` `regions` gives its own box and areas.
| Thing | Value |
|---|---|
| Arena `mpl_arena_a` bounds | x -16.0 to 16.0, y -14.4 to 9.0, z -78.1 to 78.1 (long axis Z) |
| Arena goals | (0, 0, -36.04) blue and (0, 0, 36.04) orange |
| Arena mid spawns | z near -10 and 10 |
| Spawn ids | arena: blue 0-4, orange 100-104, spectators 200-211 |
| Spawn minimums | arena: 5 per team plus 1 spectator |

## Queries
`ec_read {"reads":[{"k":"space","queries":[...]}]}`, up to 64 queries per entry:
- `regions`, `ascii_map` (a top-down character map);
- `raycast`, `find_surface`, `overlap`, `nearest`, `line_of_sight`, `measure`;
- `check_placement`, `free_space`;
- `place`, `align`, `distribute`, `mirror`: preview where an op would put things, without editing.
- To apply an align or distribute, `place {ids, line_up:"x", to:"min"|"center"|"max"}` or `place {ids, spread:"x"}`:
  the same moves as the Arrange menu's Line up and Spread out.
`against` picks what to test: `collision` (the default; what the export ships: props' collision where they stand, imports with their `collision.set`, smoothing shapes; never a removed world's or a deleted backdrop piece's, so a from-scratch map shows none of its base level. When the export would refuse the level's collision it answers from the stock files and says why in `collision_basis`), `visual` (drawn triangles, slower; it passes through what the game does not draw, such as volumes, `lod_region` and spawn markers) or `bounds`. Bounds (`size`, `c`, overlap) are each object's drawn geometry from the moment a level opens, so a mesh built in world space on an origin pivot is found where its triangles are. `overlap` and `nearest` test it only when asked: `against:"collision"` adds `tris` (triangles touched) and `surface` (nearest point).

## Bulk queries (many rays in one query; any map)
These four default to `against:"visual"`: drawn triangles only (no marker cubes, nothing the game hides at rest); hits carry `h`, `kind`, `dist`, `normal`, `material`.
- `grid`: rays along an axis from the face of a `box` (`{lo,hi}` or `{center,half}`, or `region`), one per cell: `spacing` (m) or `cells:[nu,nv]`, up to 16384. `rows` are `[i,j,h,kind,dist,normal,material]`; `first`, `step` and `from_Y` give each cell's origin. `summary:true` keeps `hits_by_id`, `misses` and `miss_cells`. `rays:[{from,dir,max?}]` casts a list instead.
- `visible`: what a view cone sees: `from` (point or id), `dir`, `fov` (60), `range`, `samples` (48 per side); rows `[h,kind,rays,share,nearest]`, plus `sky`.
- `holes`: a grid that reports misses as findings: one per connected gap with `at`, `cells`, `area_m2`, `near` ids and a `fix`. Make the box span the surface: a deleted floor tile shows up, open floor beyond the box edge does too.
- `overlaps`: `duplicate` (same mesh, same box: delete the copy), `same_space` (different meshes in one box) and, with `surface:"a:N"`, `pokes_through` (geometry on both sides of that surface, with a `move` that clears it). Scope with `box`, `region` or `ids`.
A 64x64 grid runs in milliseconds once the level's pick trees exist; the first visual query builds them.
```json
{"k":"space","queries":[
  {"q":"grid","box":{"lo":[-8,0,-8],"hi":[8,4,8]},"dir":"-Y","cells":[64,64],"summary":true},
  {"q":"holes","box":{"lo":[-6,-0.2,-6],"hi":[6,0.3,6]},"spacing":0.25},
  {"q":"visible","from":[0,1.6,0],"dir":"+Z","fov":70},
  {"q":"overlaps","region":"level"},{"q":"overlaps","surface":"a:12"}]}
```
Faces below object level (the `faces` read, `face.split` by selector): the `shape` topic. Mirroring and N-way copies:
the `symmetry` topic.

## Placement relations (`place` op)
`at`, `on`, `near` + `dist`, `between`, `facing`, `yaw`, `offset`, `grid_snap`, `snap:"surface"`, `avoid_overlap` + `clearance`, `region`.
- The solver is deterministic; every result reports how far it moved objects from what you asked.
- `guard.max_residual_m` rolls back a placement that was not met.
- When nothing fits, the op fails with the best candidate in the error.

## Worked example: scatter 6 copies in a 20 m square, 4 m apart, 1 call
```json
ec_edit {"label":"Mid pads","ops":[
  {"op":"scatter","from":"a:<pad>","box":{"center":[0,0,0],"half":[10,0,10]},"n":6,"min_spacing":4,"seed":7}],
 "guard":{"expect":{"added":"6"}}}
```
