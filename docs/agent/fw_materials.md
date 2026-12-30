# Materials: Both sides, preview and map rows

The agent reads and sets what Details > Look and the Materials window show, through the same calls.

- `material.describe {ref}` adds three rows:
  - `both_sides`, `{on, available, fronts, backs, why?}`: whether every face of the imported models drawing the
    material has a back face. `why` says why it can't be changed: a game model also draws the material, or no
    imported model draws it.
  - `preview_shape`: `sphere`, `cube` or `plane`, the shape of the moving picture.
  - `preview_light`: `level` (the probe and light volume where the material is used) or `neutral` (neither).
- `material.both_sides {ref, on}` turns Both sides on or off as one undo step. Off takes out every back face it
  added, so a re-import brings none back. It is refused, with the reason, for a material a game model draws: copy
  the material for the imported model first.
- `material.preview {shape?, light?}` sets the Materials window's Shape and Light and returns `{shape, light}`. With neither it
  only reads them. A wrong word is refused with E_ARGS.
- `ec_render {"material", "ball": "moving", "shape", "light"}` renders one picture with that shape and light
  without changing the page's choice.
- A map row names its texture by the game's name for it (or "Texture from <level>") with its size, format and
  memory, never a hex key.
- Editing a converted material that still has the game's key makes the map's own copy first, in the same undo
  step, from any route (`material.set`, Details > Look or the Materials window). The props keep drawing it. A
  project saved before that shows `MAT.CONVERTED.STOCK_KEY`, naming the material; its fix makes the copy.

Examples:
- `{"op":"material.both_sides","ref":"mat:<hex>","on":false}`
- `{"op":"material.preview","shape":"cube","light":"neutral"}`
