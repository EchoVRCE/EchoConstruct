# Library: favourites, kits, shared files

The Library's starred and recent props, kits kept from a selection, and .eckit files that share kits and prefabs.

- `{"op":"library.lists"}` reads the starred props (in the order starred) and the last ten placed from the Library (most recent first), each `{key, label}`. Per project; it changes nothing.
- `{"op":"library.favourite","key":"<key from library.lists>"}` stars a prop as its tile's star does (`"on":false` unstars; `label` is optional). A key can also be `<level>/<actor id>/<model id>` in 16 hex digits each. Saved with the project at once; not an undo step.
- `{"op":"kit.save_selection","title":"Cover set"}` keeps the selected objects (or `ids`, which become the selection) as a new kit on the Kits shelf (Library > Kits, Save selection as kit). Only the stock level's own objects can be kept; others are named in warnings.
- `{"k":"own_pieces"}` lists the user's own pieces (Library > Mine) once the user allowed it (`E_NEEDS_USER`: read again when `{"k":"asked"}` says done); `{"op":"piece.place","title":"Goal corner","at":[0,0,4]}` places one with its scripts, sounds and materials. `piece.save {title, ids?}` and `piece.delete {title}` ask the user first; `{"k":"asked"}` tells how that went.
- `{"op":"share.export","kind":"kit","key":"<kit key>","file":"<full path>.eckit"}` writes a kit or prefab (`kind`) as a .eckit file to share. Game objects go by key, never as files; `imports` adds your own imported models to a kit, and one made from the game's files is listed in `by_reference` instead of carried. An existing `file` is `E_EXISTS` and is left as it is unless you pass `replace:true`, which you do only when the user asks to write over it.
- `{"op":"share.import","file":"<full path>.eckit"}` adds a kit or prefab file. A kit needs a saved project with nothing unsaved: its models go beside the project and the project reopens; a taken name gets a number. It is the only op in its call.
