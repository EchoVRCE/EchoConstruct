# Importing models: file types

The import job takes the same files as the editor's Import dialog: `.glb`, `.gltf`, `.obj`, `.blend` and `.fbx`.

```json
ec_job {"op":"start","kind":"import_model","file":"<full path>/ship.fbx","name":"ship","at":[0,0,0]}
```

- `.blend` and `.fbx` files, and glTF files packed with Draco or meshopt compression, are opened through Blender
  installed on the user's PC. The first import of such a file takes a few seconds; importing the unchanged file
  again does not start Blender.
- When Blender is not installed the job is refused with the sentence the dialog shows. Pass that sentence on to the
  user: install Blender, or export the model as plain glTF (`.glb`, compression off) from the 3D tool.
- Triangle strips and fans, sparse accessors, mirrored objects and an OBJ without its `.mtl` import as they are drawn.
