# Playbook: materials and models

What exists for looks and imported geometry. Sounds have their own playbook: `ec_docs {"topics":["audio"]}`.

## Materials
- A game material is a stock shaderset with parameters; there is no shader authoring. A custom material is a copy of one (its base) with its own colour, roughness, glow or maps, and ships with the level.
- `{"k":"catalog","domain":"materials"}` lists the level's game materials (`source:"project"`: the custom ones), each with its `id` (`mat:<hex>`), pass and users. `{"k":"scene","op":"find","count_only":true,"group_by":"material"}` counts objects per slot-0 material; `"where":{"slot_material":{"slot":0,"material":"mat:<hex>"}}` finds them.
- Scene rows carry slot materials: `"fields":["h","mats"]` in a `find`, and every `get`, list every one of each object's slot materials. A response showing a custom one adds `materials:{"mat:<hex>":{label, base, reach, note?}}`: `reach` is `this_level`, `other_levels` or `not_indexed`, `note` the gate's sentence.
- `material.create {from, name}`: `from` is a game material, a custom or imported one (copied, maps too) or `{"preset":"opaque|cutout|translucent|additive|glass"}`. It adds the new `mat:<hex>`; bind it with `as` and later ops name it `$m`.
- `material.set {ref, set}` maps socket ids to values: `colour` [r,g,b], `roughness`, `metal`, `glow_colour`, `glow_strength`; a map socket takes `"tex:<id>"`, `"map:<hex>"` or `"default"`; `"reset"` restores the base's value. One bad socket refuses the whole set (`MAT.SOCKET.*`) and changes nothing.
- `material.assign {ids, slot, material, scope?}` puts a custom material on props: `slot` is an index or `{"material":"mat:<hex>"}` (every slot drawing it); `scope:"everywhere"` also changes every other copy of the same model. A slot the editor's gates refuse answers their `MAT.SLOT.*` code and the batch changes nothing. For many targets, run it with `dry_run:true, return:"full"` first: the op's `value.fits` names each target's fit.
- `submesh:<n>` in place of `slot` assigns one part of an imported model. A model that moves (the ready-made door) takes no custom material: `material.set` its own.
- `material.pass {ref, pass}` (`drop:true` accepts lost settings), `material.rename {ref, name}`, `material.delete {ref}` (refused while in use).
- Layers, presets, fix-its, faces: `ec_docs {"topics":["material_layers"]}`.
- Glass: blend-mode-12 glass without transmittance adds light over what is behind it rather than hiding it. Non-opaque materials never block bake light.
- Export, edit and re-import texture files (`texture.*`, `mesh.export`): `ec_docs {"topics":["textures"]}`.

## Models and custom props
- Models (`.glb`, `.gltf`, `.obj`) are imported in the editor, or by an import job: `ec_job {"op":"start","kind":"import_model","file":"<full path>","name":"crate","at":[0,0,0]}`, then `status` until `done`; its `result` names the model and the placed objects. Full local paths only: `..`, network paths, links and game-folder files are refused.
- `{"k":"catalog","domain":"models"}` lists the imported models. `create {from:{model:"crate"}, at}` places one more copy of it, with the import's collision and materials; `prop.make` with `shape` (`simplified`, `exact`, `convex`) rebuilds a prop's collision.
- `model.lods {model:"crate", levels:"auto"}` gives an imported model simpler detail levels for far away; the name is the one the catalog lists.
- `prop.make {id, model, shape?}` turns an existing static prop into one drawing a one-part imported model.
- Imported meshes need collision to be walkable: check with a `space` raycast `against:"collision"`.
- Once placed, a custom prop is an ordinary object: `copy_of`, `place`, `array`, `scatter`, `mirror` and `set_fields` all work on it.
- `{"k":"catalog","domain":"templates"}` lists the object kinds, `components` the components `add_component` takes.

## Rules
- Don't import from outside folders the user approved.
- Re-bake after look changes: lighting goes stale (`ec_docs {"topics":["lighting"]}`).

## Worked example: a red glossy material on 3 props, 3 calls
1. `ec_read {"reads":[{"k":"scene","op":"find","count_only":true,"group_by":"material"}]}`: pick a `mat:<hex>` with 3 or more users.
2. `ec_read {"reads":[{"k":"scene","op":"find","where":{"slot_material":{"slot":0,"material":"mat:<hex>"}},"fields":["h"],"limit":3}]}`.
3. One undo step:
```json
ec_edit {"label":"Red gloss","ops":[
  {"op":"material.create","from":"mat:<hex>","name":"Red gloss","as":"$m"},
  {"op":"material.set","ref":"$m","set":{"colour":[0.8,0.05,0.05],"roughness":0.1}},
  {"op":"material.assign","ids":["a:1","a:2","a:3"],"slot":{"material":"mat:<hex>"},"material":"$m"}]}
```

## Worked example: a row of ten from one custom prop, 2 calls
Call 1: `ec_read {"reads":[{"k":"scene","op":"find","where":{"name":"*pillar*"},"limit":3}]}`.
Call 2 (`a:<n>` from call 1):
```json
ec_edit {"label":"Pillar row","ops":[
  {"op":"array","id":"a:<n>","n":10,"step":[0,0,3]}],
 "guard":{"expect":{"added":"9"}}}
```

