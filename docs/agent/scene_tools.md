# Scene tools: groups, bookmarks, view, selection

Groups, Scene filters, camera bookmarks, the editor's hide, isolate and lock, camera views, Select similar and the placement options; then track, backdrop, launch tubes, smoothing collision and the face tool.

## Groups, Scene filters and camera bookmarks

Groups and camera bookmarks are editor-side: they are kept beside the project in `<project>.scene` and never exported, so `scene.*` ops make no undo step. `scene.group` names objects (one group each), `scene.select_group` selects them again, `scene.ungroup` forgets the group. `scene.find` is the Scene list's Gameplay / Lights / Sounds chips and material filter; `scene.similar` is Select similar (by type and model, or by material). `scene.bookmark` saves a view in slot 1-9, `scene.go` moves the viewport there, `scene.list` lists both. `view.frame` moves the viewport to fit objects, as F does, without touching a bookmark: `{"op":"view.frame","ids":["a:12","a:40"]}`. The user sees "The assistant framed: Door A, Door B" with Back (the view before) and Dismiss; hidden objects are framed too and named "(hidden)".

## Editor view: hide, isolate, lock
Editor view only: the level, the export and every read are unchanged, no undo step, saved with the project.
- `{"op":"view.hide","ids":["$a"]}` hides objects and what is under them (`"on":false` shows them again) and returns the counts. `{"op":"view.lock","ids":["$a"]}` locks them (`"on":false` unlocks): still drawn, but viewport clicks go through and the gizmo and Details cannot change them. Agent ops still edit what they name.
- `{"op":"view.isolate","ids":["$a"]}` hides everything but `ids` and what is under them; with no ids it leaves isolate and brings back exactly what was hidden before. `{"op":"view.show_all"}` shows every hidden object and leaves isolate; locks stay.
- `{"k":"view"}` (ec_read): how many objects are hidden and locked, whether isolate is on, and the first 100 of each.

## Camera, selection, placement options
- `{"op":"camera.view","view":"top"}`: a flat top, front or side view of the selection (or the level); `"perspective"` goes back.
- `{"op":"select.similar","ids":["$a"]}` selects every object of the open level that uses the same model (or, without one, the same parts) as the targets or the selection.
- `{"op":"scene.rename_bookmark","slot":1,"name":"Blue goal"}` renames a camera bookmark (slot 1 to 9).
- `{"op":"snap.options","random_turn":true,"turn_step_deg":90}` sets the Placement options props are dropped with: a random turn in turn_step_deg steps (0 = any angle), a random size between size_min and size_max (`random_size`), and `align_to_surface`. The flags are true or false; it returns all of them.

## Track, backdrop, launch tubes, smoothing collision, face tool

- `track.insert {after, at}`, `track.delete {id}`, `track.move {id, to}`: combat payload track points (a:<n>); an unknown point's refusal lists them from start to end; a level without a cart refuses.
- `backdrop.delete {pieces:[{mesh_row, first_index}]}`, `backdrop.restore {}`, `backdrop.material {piece, material}`: an unknown piece's refusal lists the pieces; material "own" draws the piece's own.
- `backdrop.hide {pieces:[{mesh_row, first_index}], hidden}` is Details' Hide piece (`hidden:true`) / Show piece (`false`) for any number of pieces in one undo step: a hidden piece is neither drawn nor exported. Use it to keep a piece out of the view and the export without deleting it; a bad piece's refusal lists the pieces.
- `tube.move_one {id, by:[x,y,z], turn?}` moves one object of a launch tube alone, by `by` metres and `turn` degrees about world up, as the tube section's Move selected object does; it writes no tubes record. Use it for a tube that cannot move as one; to move a whole tube, set launch_tube's position and yaw.
- `smoothing.add {kind?, at, half, rot?, preset?|custom?}` returns the shape's key (a panel's thickness is fixed; its `half` z is ignored); `smoothing.box`, `smoothing.filter`, `smoothing.delete` take it, or a piece's `col:<n>` id from `find {kinds:["collision"]}`.
- `face.split {id, faces:[[mesh_row, triangle]], delete?, every_copy?, cut_collision?}` splits faces off into a new object (in `added`), or deletes them.

