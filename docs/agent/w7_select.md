# Selecting, pivots and Sets

Everything the More menu's selecting and the Scene list's folders do is reachable with the generic ops.

## Extending a selection
- `{"op":"select.inverse"}` selects every object that is not selected now.
- `{"op":"select.children"}` replaces the selection with what is directly under each selected object; run it again to go
  one level further down. `{"op":"select.parent"}` goes up.
- Hidden and locked objects are left out, as a click in the viewport leaves them out. The result says how many:
  `{"selected":12,"left_out_hidden":3,"left_out_locked":1}`.
- To find without selecting: `find {"kinds":["actor"],"where":{"children_of":"a:12"}}`.

## Pivot
The gizmo turns and scales a selection about a pivot. It is the `pivot` field of the `selection` entity:
`{"op":"set_fields","kind":"selection","id":"selection","fields":{"pivot":"centre"}}`.
`last` is the last selected object (the default), `centre` the middle of the selection, `each` every object about its
own origin, `bottom` the middle of the selection's underside. It is view state, saved with the project.

## Sets
A set is a named, coloured list of objects to select, show and lock together. An object can be in several sets. Sets
are kept beside the project and are never part of the exported map; changing one is not an undo step.

- List them: `find {"kinds":["set"],"fields":["*"]}`. Fields: `name`, `colour` (red, orange, yellow, green, teal,
  blue, purple, grey), `shown`, `locked`, `members` (how many are in the level).
- Make one, or add to one: `{"op":"set_fields","kind":"set","id":"set:Blue side","fields":{"add":"a:12, a:14"}}`.
  A name no set has makes that set. `remove` takes objects out.
- Hide or lock the members: `"fields":{"shown":false}`, `"fields":{"locked":true}`. This is the Scene list's own
  eye and lock, so `view.show_all` brings them back.
- Rename: `"fields":{"name":"Orange side"}`. Remove the set and keep its objects: `"fields":{"name":null}`.
- The members: `find {"kinds":["actor"],"where":{"in_set":"Blue side"}}`; everything else:
  `"where":{"not":{"in_set":"Blue side"}}`. Select them: `{"op":"select","ids":{"where":{"in_set":"Blue side"}}}`.

## What uses an asset
`find {"kinds":["actor"],"where":{"uses":"mat:<hex>"}}` lists the objects that draw with a material;
`"uses":"<imported model's name>"` lists the objects placed from an imported model (names as `find` kind
`import_source` returns them).
