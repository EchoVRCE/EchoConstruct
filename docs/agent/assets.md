# Assets: imported models, material drops, own copies

Re-importing and removing imported models, dropping a material as the GUI does, and giving the map its own copy of a game texture, material or settings file.

## Imported models: re-import, remove unused

- `ec_job {"kind":"model_reimport","name":"crate_a"}` re-imports a model from the file it came from (the Assets
  Library > Mine's Reimport): placements, materials and collision are kept, and it is one undo step. `"file":"<another .glb/.obj>"`
  re-imports from another file; `"force":true` re-imports even when the content is unchanged. The job's result has
  `reimported` (false when the file had the content last imported). `E_MODEL_UNKNOWN` lists the imported models.
- `{"op":"model.remove_unused"}` drops imported models no object places (`UI.ASSETS.NONE_UNUSED` when none).

## Imported models: Always reimport
Each imported model is an `import_source` entity, `src:<name>`, with `name`, `file` and "Always for this model"
(alias `auto_reimport`): the source watcher chip's switch, so a change to the file reimports the model without asking.
Saved with the map; Undo does not revert it. The chip's button also reimports at once: `ec_job start model_reimport {name}`.

    {"op":"set_fields","id":"src:crate","fields":{"Always for this model":true}}

## Drop a material on an object, as the GUI does
Dropping a material tile on a prop in the viewport is one slot assignment. A game material (key `0x<hex>`): `material.swap_slot {ids, slot, material, scope}`. A custom or imported material (`$m`): `material.assign {ids, slot, material, scope?}`. Read the slots first (`material.describe` or the scene read) and pick the slot by its material name; the GUI asks "Which part?" the same way when the prop has several.

<!-- --- W6b-AGENT-5 -->

## Worked example: import a mesh as a prop and mirror it, 3 calls
1. `ec_job {"op":"start","kind":"import_model","file":"<full path to crate.glb>","name":"crate"}`.
2. `ec_job {"op":"status","job":"j:<n>"}` until `done`.
3. Place and mirror in one undo step:
```json
ec_edit {"label":"Crates","ops":[
  {"op":"create","from":{"model":"crate"},"at":[6,0,-20],"as":"$c"},
  {"op":"mirror","ids":["$c.added"],"mode":"rotate_180","center":[0,0,0]}]}
```

## Remove one model, own copies
- `{"op":"model.remove","name":"<imported model>"}` removes one imported model from the project (the Assets row's Remove), one undo step; refused while an object or prefab uses it, naming what does.
- `{"op":"resource.duplicate","kind":"material","name":"0123456789abcdef"}` gives the map its own copy of a game texture or material it holds (`kind` texture, material or material_edit; `name` its hex name), under the map's own name, re-points the map's uses and marks the copy derived_from the game's asset, one undo step. A second call returns the existing copy; DUP.* codes name what it cannot re-point.
- `{"op":"create","from":{"settings_copy":{"ids":["a:12","a:40"]}}}` is the settings-file picker's Make my copy...: the stock settings file those objects load becomes the map's own "<file> (my copy)", and every object loads it, one undo step. `at` is not used; the game's file is never written.
