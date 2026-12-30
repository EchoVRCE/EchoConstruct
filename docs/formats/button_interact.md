# CR15ButtonInteractCR (button component) record

One flat table per level: a 0x38-byte header (+0x08 data bytes, +0x28 and +0x30 row count), then
0x128-byte rows. Names follow the engine's own reflection order for the component data; offsets were
confirmed against its setup and update code and a census of every stock row. Registry layout:
`src/spec-registry/presentation_layouts.cpp` (`kButtonInteractFields`).

| off | size | name | kind |
|---|---|---|---|
| 0x00 | 8 | name (component instance name; default rad_hash("r14buttoninteract")) | sym |
| 0x08 | 8 | actornodeid | sym |
| 0x10 | 2+2+4 | actorid, numpooled, lookup_flags | u16,u16,u32 |
| 0x18 | 4 | component_flags: 0x1 DisableComponentOnInit, 0x2 EditorOnly, 0x4 PIECompliant, 0x8 NeedsActorData, 0x10 TouchOnly, 0x20 LockDownWhenPressed, 0x40 AttachToModel, 0x80 UseModelShape, 0x100 UseDebugDraw, 0x200 UseJointMovement, 0x400 ControllerOnly, 0x800 DebugDrawInactive, 0x1000 NearGrabbableSurface, 0x2000 UseBoxScale | bits |
| 0x1C | 4 | pad | u32 |
| 0x20 | 4x5 | requiredpressdistance, maxpressdistance, releasedownmargin, releasesidemargin, requiredpressangle (radians) | f32 |
| 0x34 | 4 | pad34 | u32 |
| 0x38 | 8x3 | attachmodelname, attachjointname, attachrefpointname (components / joint / refpoint on the button actor) | sym |
| 0x50 | 12x4 | triggerminbounds, triggermaxbounds, modelattachpushdir, modelattachoffset | vec3 |
| 0x80 | 40 | buttonbox: position vec3, orientation quat (xyzw), halfsize vec3 | box |
| 0xA8 | 32 | buttonboxpushtransform: orientation quat, position vec3, scale f32 | xform |
| 0xC8 | 8x4 | pressstartedevent, pressedevent, releasedevent, fullydepressedevent | sym (-1 = none) |
| 0xE8 | 16 | debugcolor rgba | f32x4 |
| 0xF8 | 24 | buttonmodel actor ref {nodeid, type u32, pad u32, component sym} (registry name `actor.*`) | ref |
| 0x110 | 8x3 | readysceneset, pressedsceneset, disabledsceneset | sym |

## Press signal
On each state change the component posts its event symbol through the engine's generic event post
with the sender = the button's actor and component name: press started (+0xC8), pressed (+0xD0,
when the press passes requiredpressdistance), released (+0xD8), fully depressed (+0xE0). A value of -1
posts nothing. LockDownWhenPressed keeps the button down after `pressed`. A script receives the press
by listening for that event name on the button's actor (an ordinary on-event listener).

## Canvas link
The button does not name a canvas element. Buttons on screen kiosks share their actor with a
CCanvasUICR (about 90% of stock button actors); the canvas's own pointer behaviours (canvas.md) drive
hover and press visuals. Companion components: `data/ui/button_census.tsv`.

## Not proven
How stock kiosks whose four event symbols are all -1 deliver a press to script (most stock rows):
the canvas pointer behaviours or a script expression on the button state are the candidates.
