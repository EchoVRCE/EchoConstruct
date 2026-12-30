# Run by the editor's .blend import through the user's own Blender, headless:
#   blender -b --factory-startup <file.blend> --python-exit-code 1 --python export_glb.py -- <out.glb>
# Writes the scene's visible objects as one binary glTF, modifiers applied, +Y up (glTF's own basis).
# Point, spot and sun lights go out as KHR_lights_punctual in Blender's "compat" units (W / 4 pi for
# a point or spot, W/m^2 for a sun). glTF has no area light; each one is named on an
# EMK2_SKIPPED_LIGHT line so the editor can say it was left out.
import sys

import bpy

out = sys.argv[sys.argv.index("--") + 1]
for obj in bpy.context.scene.objects:
    if obj.type == "LIGHT" and obj.visible_get() and obj.data.type not in ("POINT", "SPOT", "SUN"):
        print("EMK2_SKIPPED_LIGHT " + obj.data.type + " " + obj.name)
bpy.ops.export_scene.gltf(
    filepath=out,
    export_format="GLB",
    export_apply=True,
    export_yup=True,
    use_visible=True,
    export_lights=True,
    export_import_convert_lighting_mode="COMPAT",
)
print("EMK2_EXPORT_GLB_OK " + out)
