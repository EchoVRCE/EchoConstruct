# Playbook: texture files

Extract a material's texture as a PNG, edit it with your own tools, and put it back, as the Materials window's slot buttons do. Use it when a recolour is not enough, e.g. the colour to change is one part of a larger texture.

## Ops
- `material` is a level material's `mat:<hex>` (`{"k":"catalog","domain":"materials"}`). `input` is the slot's hex symbol, or a role (`albedo`, `normal`, `surface`, `emissive`, `opacity`) the material has one input of; a bad `input` refuses listing the slots.
- `texture.export {material, input, path?, replace?}` writes the largest mip of what the slot samples. Without `path` it goes to the agent work folder; `value` gives `file`, `width`, `height`.
- `texture.import {material, input, file, scope, ids?}` puts the file in the slot. `scope` is `everywhere`, or `only_selected` with the props in `ids`.
- `component.import_texture {id, component, field, file}` puts an image file in a component card's texture slot (a Decal's Colour, Components, Glow or Opacity), as the card's Import image... does: the file becomes a project texture the slot names, one undo step. `field` is the slot's label; a bad one refuses listing the card's texture slots. `value` gives `texture`. It encodes inside the call (no `texture_prepare`). To use a texture the level or project already has, `set_fields` takes its name or id (`"fields":{"Colour":"<name>"}`), as any picker row takes its picker's choices; "" is None.
- `texture.reload` (the slot's own file again), `texture.reset` (the material's own map) and `texture.use_map {texture:"map:<hex>"}` (a map this level already uses; a bad one lists the choices) take the same `material, input, scope, ids?`.
- `texture.tint {material, input|"auto", scope, ids?, srgb?, mode, hue?}` is the panel's texture colour, always made from the slot's stock map. `mode` is `recolour`, `multiply`, `auto` or `hue_shift`; `srgb` `[r,g,b]` (0 to 1) is the colour. `hue_shift` takes `hue` (`from:[lo,hi]`, `to`, `sat_scale?`, `feather_deg?`) in degrees (lo above hi wraps) and moves only those hues, keeping luminance, so white trim stays white. Encode it with the same `texture_prepare` job plus `mode`, `srgb`, `hue`. `texture_slot` rows show `tint.mode` and its parameters.
- `mesh.export {ids, path?, keep_world_position?, every_lod?, whole_object?, part?}` writes the props' models as one `.glb` with their maps. A model file comes back in with the `import_model` job (`ec_docs {"topics":["materials_models"]}`).

## Rules
- The encode runs off the UI thread. Before `texture.import` or `texture.reload`, start `ec_job {"op":"start","kind":"texture_prepare","material":"mat:<hex>","input":"albedo","file":"<full path>"}` (no `file` for a reload) and wait for `done`. Without it, or after the file changed, the op refuses `E_NOT_PREPARED`; `error.call` is that `ec_job` call, sent back as it is with the material and input keys, and `error.call_names` names them (`material_name`). Each encode is kept per (material, input, file): one image prepared for two materials is two jobs, and applying one leaves the other ready.
- Prepared encodes wait until an op installs them, so prepare a whole batch, then import it. They are held up to 2 GB; past that the oldest go, and their op refuses `E_NOT_PREPARED` saying the job's result was evicted, with the call to re-run in `error.call`.
- `ec_job {"op":"list","kind":"texture_prepare"}` (or `status` without a `job`) lists this session's jobs with their state and file; `state` filters them.
- `find`'s `pixels` fields measure what the slot draws now, so they show an import or tint at once.
- Paths are full local paths with the right extension; ones inside the game folder, the corpus or the project's folder are refused (`E_PATH`).
- One `ec_edit` is one undo step; undo restores the slot's previous texture.

## Worked example: move one hue in a texture, 2 calls
1. `ec_job {"op":"start","kind":"texture_prepare","material":"mat:<hex>","input":"albedo","mode":"hue_shift","hue":{"from":[340,20],"to":210,"feather_deg":12},"wait":true}`; start one per slot first for a batch, and wait on the last.
2. `ec_edit {"label":"Retint","ops":[{"op":"texture.tint","material":"mat:<hex>","input":"albedo","scope":"everywhere","mode":"hue_shift","hue":{"from":[340,20],"to":210,"feather_deg":12}}]}`. A re-run `find` shows the new pixels; renders are not a check.

## Worked example: recolour one part of a texture, 4 calls
1. `ec_edit {"label":"Export","ops":[{"op":"texture.export","material":"mat:<hex>","input":"albedo"}]}`: `value.file` is the PNG.
2. Edit the PNG with your own tools; keep its size.
3. `ec_job {"op":"start","kind":"texture_prepare","material":"mat:<hex>","input":"albedo","file":"<value.file>"}`, then `status` until `done`.
4. `ec_edit {"label":"Recolour","ops":[{"op":"texture.import","material":"mat:<hex>","input":"albedo","file":"<value.file>","scope":"everywhere"}]}`.

## Convert and swap materials
- `material.convert {id|ids, material, scope?, glow?, drop_maps?}`: Convert to standard on a stock material key the props draw; scope only_selected (default) or everywhere.
- `material.swap_slot {id|ids, slot, material, scope?}`: draws the model's material slot with another material key.
