# Recipes: common tasks on any map

Each recipe scopes by what the open map has, so it works on the arena, a combat map, the lobby or a new map. Put in your own boxes, names and hues; `ec_docs {"ops":["<op>"]}` gives exact signatures.

## Orient first
`ec_read {"reads":[{"k":"scene","op":"summary"},{"k":"describe"}]}`: object counts, the kinds and the map's `regions`. Every map has `level`, and each named trigger volume is a region by its name. On maps with two team sides (e.g. arena), `blue_half`, `orange_half`, `mid`, the bases and the goals exist too. Scopes that need no region: `box`, `within` {around, radius}, `inside:"<zone or object id>"`, `in_selection:true` (what the user selected), `name`, `kind`, `component`, `material`.
Several steps: `ec_history {"op":"checkpoint","name":"before recolour"}` first; `revert_to` undoes them all.

## Recolour a theme (a combat map: the red trim in one wing)
1. `{"k":"find","where":{"box":{"center":[40,0,0],"half":[15,8,25]}},"filters":[{"field":"*colour*","op":"hue_between","value":[340,20]},{"field":"*colour*","op":"sat_gt","value":0.15}],"summary":true,"pixels":"wait"}`: counts per kind, hue buckets, samples.
2. A colour the wing shares with the rest of the map (a material or texture both use) is often neutral trim: add `"except":{"where":{"box":<an area you keep>}}` to drop it.
3. The same query as one op: `{"op":"set_fields",<where, filters, except>,"fields":{"*colour*":{"hue_to":210,"only_hue":[340,20],"feather":12}},"dry_run":true}`. Check `would_change`, `skipped` and `samples`, then send it without `dry_run` in an `ec_edit` with `"guard":{"max_new_errors":0}`: one undo step.
4. Texture slots in the results: start `texture_prepare` with `mode:"hue_shift"`, `"hue":{"from":[340,20],"to":210}` for each, wait, then one `ec_edit` of `texture.tint` ops (topic `textures`).
5. Verify by re-running the find: `pixels` reads what each slot draws now. Not with renders.
A broad request ("make this wing blue") wants `hue_to`, which keeps each colour's saturation and brightness; an exact one ("#2AA800") wants `[r,g,b]` in the field's own (linear) units.

## Colour one object (one goal of the arena)
1. `{"k":"find","kinds":["actor"],"where":{"tag":"goal"}}`, then `{"k":"describe","id":"a:<goal>"}`: `colour_sources` lists what colours it, each with its `sub`, `colour` (linear) and whether it can be set.
2. `{"op":"set_fields","id":"a:<goal>","sub":"<that sub, e.g. 0:script_team>","fields":{"colour":[0.8,0,0.6]}}`. The other goal keeps its colour. It is the Colour section of the window's Details.

A wall you made, or an imported model, has its colour in its material. Red and glossy: `{"op":"set_fields","kinds":["material"],"where":{"ids":["a:<wall>"]},"fields":{"base.colour":[0.8,0.02,0.02],"surface.roughness":0.1}}`.

## Retune the lights in a room (the lobby)
`{"op":"set_fields","kinds":["light"],"where":{"within":{"around":"a:<object in the room>","radius":12}},"fields":{"colour":{"hue_to":35,"sat_scale":0.6},"intensity":2.5},"dry_run":true}`, then apply. Lights match only `region`, `box` and `within`. Say lighting is stale and offer `bake_preview`.

## Swap a material set (any map)
`{"k":"find","kinds":["material"],"where":{"in_selection":true},"fields":["*"]}` lists what the selected props draw. Then one `ec_edit` with a `material.assign {"ids":{"where":{"in_selection":true}},"slot":{"material":"mat:<old>"},"material":"mat:<new>"}` per pair.

## Change rules (arena or combat)
`{"k":"find","kinds":["rules"],"fields":["*"]}` lists every editable value by path, then `rules.set` (topic `project`). Change only what the user named.

## Rename and re-parent a map (a new map)
`{"op":"level.set","fields":{"map_name":"hangar_duel","parent_level":"mpl_combat_war_room"}}`; a bad name or parent refuses with the valid form.

## Extract, edit, reimport a texture (any map)
`texture.export` writes a PNG; edit a copy outside the game, corpus and project folders; start a `texture_prepare` per file (a whole batch is fine), wait for the last, then one `ec_edit` of `texture.import` ops (topic `textures`).

## Add a zone and tie objects (a new map)
`{"op":"zone.add","around":{"where":{"name":"room_*"}},"tie":true,"name":"Side room"}`, then the `vis_check` job (topic `visibility`).
