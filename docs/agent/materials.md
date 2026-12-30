# Materials for agents (MATED)

The Materials window and these ops call the same material APIs. A material is `mat:<key hex>`.

## Read everything first: `material.describe {ref}`
Returns the window's content: `sections` (label, drawable, why, control indices), `controls`
(`{id, label, section, kind, value, min, max, enabled, why, help, quest, map}`), `uv` (channel, rotation, scroll, why,
`linked`, `groups`), `recipes` (map input id to its layer recipe) and `quest` (outcome, stand_in, summary, losses).
A control with `enabled: false` cannot be written; `why` says why. A `quest` sentence means Quest converts or loses it.

## Values and tiling: `material.set {ref, set}`
Socket ids from `describe` take numbers, `"tex:<id>"`, `"map:<hex>"`, `"default"` or `"reset"`. Tiling fields go in the same
`set`: `uv.tile_u`, `uv.tile_v`, `uv.offset_u`, `uv.offset_v`, `uv.rotation`, `uv.scroll`. They are relative to the look's own
tiling (2 = twice as dense as the game material). Add `uv.group: "<prefix>"` to set one group on its own, absolutely.
Everything in one batch is one undo step; one bad field changes nothing.

## The same controls through `describe` and `set_fields`
On a project material (`mat:<hex>`, origin custom, imported or converted) `describe` lists every look value and the tiling
as fields, so `set_fields` reaches each Materials window control without a material op: `uv.tile_u`, `uv.tile_v`,
`uv.offset_u`, `uv.offset_v` (and `uv.rotation`, `uv.scroll` where the look can) are the linked tiling;
`uv.<group prefix>.<field>` sets one group absolutely; `uv.<group prefix>.linked: true` makes an overridden group follow
the linked tiling again. Values and tiling in one `set_fields` are one undo step.

## Finding a look that can do something: `material.suggest`
`want` takes capability names, including `"uv.tiling"` for looks whose shader tiles (P1). Rebase with `material.rebase`.

## Maps made from layers: `ec_job kind texture_recipe {ref, input, recipe}`, then `material.texture`
The job makes and encodes the map off the frame; `material.texture {ref, input, recipe, scope?}` with the same three installs
it (one undo step). Without the job it refuses `E_NOT_PREPARED`. Image layers take `"file": "<full path>"`; the file is copied
into the project's sources. The job asks the user before it reads a file: `E_NEEDS_USER`, then send it again when
`{"k":"asked"}` says done; one yes is for one try. A bad recipe is refused `MAT.RECIPE.ARGS` naming the JSON path.

## Shader parameters by name: `{"k":"material.params","object":"a:12"}` (ec_read)
Each material the object draws, with its colour and its shader parameters by name: kind, authored value (linear) and
`emissive`. A parameter with no known name is left out, never shown as hex. `"emissive_only": true` keeps the emissive
ones. `{"k":"material.params","scan":"emissive"}` lists the level's objects whose materials have an emissive tint, with
the tint names: the objects the Goal flash starter can blink.

## Libraries and files
- `material.library {action: list|save|load|delete, scope: project|user, ref?, name?, overwrite?}`. `load` is two-phase:
  `ec_job kind material_import {path}` on the entry's file, then `load`.
- `material.file {action: export|import, path, ref?, name?, replace?}`. Export never writes inside the game folder. Import is
  `ec_job kind material_import {path}`, then `material.file import` with the same path (one undo step).
- `material_import` asks the user before it reads the file, as above.

## Paint layers over the whole material: `material.layers {ref, set?}`
- Without `set` it reads the stack, bottom first. With `set` it replaces the whole stack and bakes it into the
  material's own maps: one op, one undo step. `set: []` puts back the maps from before the layers, byte for byte.
- A layer is `{paints, source, blend?, opacity?, mask?, name?}`. `paints` is `colour`, `glow`, `metal`, `roughness` or
  `opacity`; metal and roughness are the Surface map's red and green. `source.kind` is `colour`, `map`, `channel`,
  `noise`, `edge_wear` or `gradient`. On metal, roughness and opacity a colour is one 0..1 value.
- `edge_wear` follows the material's bump map; without one it paints nothing and says so in the op's warnings.
- `mask` is a project texture (`tex:<hex>`, from `material.describe`); a mask of another size is resampled.
- The game sees plain textures, so a layered material exports to PC and Quest like any other. A game material refuses
  `MAT.LAYERS.STOCK`: make a project copy first (`material.create`).
