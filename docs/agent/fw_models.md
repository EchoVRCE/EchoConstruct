# Models

Import a model with its objects kept apart, and choose its collision shape:

```
ec_job {"op":"start","kind":"import_model","file":"<full path>/scene.glb","name":"scene","at":[0,0,0],
        "separate_objects":true,"shape":"convex"}
```

- `separate_objects` (true or false, default false): the Import dialog's **Separate objects**. Each object in the file
  stays its own part instead of being merged with its neighbours; one undo step places them all.
- `shape`: the Import dialog's **Collision** choice: `exact`, `convex` or `simplified` (the default). `box`, `sphere`
  and `capsule` are listed in the dialog but greyed, and the job refuses them with the same reason (E_UNAVAILABLE): the
  map export does not build those shapes yet. Any other word is refused with E_ARGS.
- `lods` (true or false): the dialog's **Keep levels of detail**, greyed there. `lods:true` is refused with the same
  reason (E_UNAVAILABLE): a map mesh holds one level of detail, so the far levels would all draw on top of the near one.
- `keep_positions` (true or false): the dialog's **Place it where the file says**. The model lands where its file puts it,
  for a room modelled in place. Without it, the model rests on `at`. Give one of the two.
- The lights in the file come along; `result.lights` names them. For another copy with its lights:
  `{"op":"create","from":{"model":{"name":"scene","lights":true}},"at":[4,0,2]}`.
- A skinned model imports as a fixed shape, in the pose it has in the file (IMP.GLTF.SKIN_FIXED), in the dialog and the job alike.

`face.split` with `plane:{..., keep:"both"}` is refused with E_UNAVAILABLE: a plane slice keeps the front or the back
for now.
