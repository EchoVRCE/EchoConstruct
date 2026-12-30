# Playbook: material layers, presets and fix-its

A material is a fixed stack of layers over one game shader: Base, Normal, Surface, Emission, Alpha, then Advanced. Every layer is a group of the shader's own handles; a layer the shader lacks is greyed with its reason, and the editor never offers a look the game won't draw.

## One name per handle
`find`, `describe` and `set_fields` on kind `material` use the same names for game and project materials:
- `base.colour` (linear rgb), `base.strength`, `base.map`
- `normal.map`, `normal.strength`
- `surface.metal`, `surface.roughness`, `surface.map`; `surface.roughness_effective` (read only: Roughness x the surface map)
- `glow.colour`, `glow.strength`, `glow.map`
- `alpha.pass` (`opaque`, `cutout`, `see_through`, `glass`, `additive`), `alpha.cutoff`, `alpha.opacity`, `alpha.map`
- `name`, `base` (the game material it is built on; writing it rebases), `origin` (`game`, `custom`, `imported`, `converted`), and read only `drawable`, `findings`, `users`, `user_edited` (the handles a re-import keeps).

The page's labels ("Metal", "Roughness", "Glow colour") are aliases in `fields`, `filters` and `set_fields`. Advanced handles keep their labels. A map takes `"tex:<id>"`, `"map:<hex>"`, `"default"` or `"reset"`.

The kind lists the project's library (every custom, imported and converted material, unused ones too; with a `where`, those its props draw) plus the game materials the props in scope draw. A game material's handles write through Details > Look (`scope:"only_selected"` gives the selected props their own copy); a project material's handles are written together.

One `set_fields` is one undo step. A refused field refuses the whole call and nothing changes: a greyed handle answers `MAT.LAYER.UNDRAWN` with its reason.

`material.layer_off {ref, layer}` (base, normal, surface, emission, alpha, advanced) resets every value and map the material sets in that layer, one undo step.

## Fix-its and rebasing
- `material.suggest {ref, want:["glow.colour"]}` lists game materials (`base`, `pass`) that draw every wanted handle plus every one the material already uses, with what carries and what drops. It never returns one that drops a wanted handle. Empty with `MAT.INDEX.BUILDING`: ask again shortly.
- `material.rebase {ref, to, pass?}` moves the material onto one: values carry by handle, maps by role. One undo step.

## Presets
`material.preset {new:"Name", preset}` makes a material from a preset; `{ref, preset}` applies one. Presets: `standard`, `painted`, `metal`, `plastic`, `glowing`, `light_panel`, `cut_out`, `decal_cut_out`, `see_through`, `glass`. A preset no game material here draws refuses `MAT.CUSTOM.NO_PRESET`. Applying one that needs a rebase refuses `MAT.PRESET.REBASE` with the dry run; pass `rebase:true` to accept it.

## Faces
- `material.assign {ids:["a:<n>"], faces, part, material}` on an imported model moves those triangles of `part` to a new part drawing the material.
- On a game prop, `faces` are `[mesh_row, triangle]` pairs (as `face.split` takes): the faces split into a piece that draws the material, in one undo step.
- `material.faces {target, part, faces, ref}` is the import form alone. `mesh.back_faces {id, part, faces}` (also `material.back_faces {target, ...}`): the game draws only the front of a face, and a material can't make faces two-sided. This adds reversed copies to an imported model.

## Seeing a material
`ec_render {"material":"mat:<hex>","ball":"both"}` (material.preview) answers two pictures: the material on a ball lit as a moving object where it is used, and the object using it as it stands (its bake). `target` picks the object; `approximate` says the preview shader is not exact.

## Textures
Edit a map's pixels by round trip: `texture.export` writes the PNG, you edit it, then `texture.import` (or `texture.reload`) brings it back. See `ec_docs {"topics":["textures"]}`.

## Worked example: make a door glow, 2 calls
1. `ec_edit {"ops":[{"op":"material.suggest","ref":"mat:<hex>","want":["glow.colour"]}],"return":"full"}`: pick a suggestion whose `dropped` is empty.
2. One undo step:
```json
ec_edit {"label":"Glowing door","ops":[
  {"op":"material.rebase","ref":"mat:<hex>","to":"mat:<base hex>"},
  {"op":"set_fields","kind":"material","id":"mat:<hex>","fields":{"glow.colour":[0.1,0.4,1],"glow.strength":4}}]}
```

## Looks lints
`ec_read validate` gives `MAT.LOOK.SHINY_MOVING` (Info) for metal >= 0.5 with roughness <= 0.35 on an import the game lights by probes (made movable, or not baked yet): a mirror in game. Its fix `make_matte` (Metal 0, Roughness 0.6, one undo step) runs through `validate.fix`; or keep the look. `MAT.LAYER.UNDRAWN` (Warning) lists stored values the base cannot draw.
