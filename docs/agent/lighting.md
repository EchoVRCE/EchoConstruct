# Playbook: lighting and bake

Lights, what goes stale, and when to bake. Light edits are ordinary ops; bakes are jobs.

## Lights
- Kinds: point, spot, directional; one directional is the level's sun. At most 7 directionals and exactly one sun.
- "Used for": Both (live and baked bounce), Runtime only, Baked only. A directional can't be Baked only; only the sun gets a baked shadow.
- `light.set {id, fields}` edits the card: Colour, Brightness, Reach, Fade ends, Distance law, Starts at; spots also Cone, Soft edge, Edge falloff; Baked shadow, Live shadow, Volumetric fog, Light shaft, This is the level's sun, Light groups. Unknown fields are refused.
- Find lights with `ec_read {"reads":[{"k":"scene","op":"find","where":{"kind":"light"},"limit":50}]}`. Selectors never match lights unless `kind` says so.
- Add one with `create {from:{light:{kind:"point","intensity":2}}, at}` (objects playbook): it is built as Add Light builds it.
- Move a light with `pose` or `transform`; copy one with `copy_of`.
- Area lights don't exist in the engine.

## Light use, attach, volumetric rows, reflection probes

- `light.set` also takes `use` ("runtime", "baked" or "both": what the light is for, in Details) and `attach` (an
  object to follow, keeping the light's world pose; `null` detaches).
- Volumetric light rows (air glow) are `vol:<row>` in `find {kinds:["volumetric"]}`. `volumetric.add {at}` (`at` is the volume's centre; its `pos` is where the volume starts),
  `volumetric.duplicate {id}` (the copy is the last row) and `volumetric.delete {id}` (later rows renumber).
- Reflection probes: `find {kinds:["probe"]}` lists the level's own set as `probe:<row>` (pos, box_centre, half). A
  level on its stock probes lists none. `ec_job {kind:"probe_fit"}` fits a set to the layout (Fit reflection probes;
  it is not applied when the layout changed meanwhile). `probe.add {at}` adds one (a stock level gets its own set
  holding the stock probes plus this one), `probe.move {id, at}` (its box follows), `probe.extent {id, half}`,
  `probe.delete {id}`, `probe.reset {}` (back to the stock reflections). Each is one undo step; bake to capture.

## Bake
| Mode | Job | Ships? |
|---|---|---|
| Quick preview bake | `bake_preview` | never: viewport only |
| Bake Lighting | `bake_final` (Draft, Normal, High, Ultra) | yes |
- Lighting goes stale on move, add, delete, a look change or a light change. New and moved objects look dark until baked. Nothing starts a bake by itself.
- Export runs a Final bake of out-of-date objects; if the bake fails, nothing is written.
- A bake is a job (`jobs` scope, a DXR-capable GPU). One runs at a time; check `ec_job` `status` now and then, not in a tight loop.
- `ec_job {"op":"cancel","kind":"bake"}` (or `"probe_fit"`, `"probe_check"`, `"lighting_fit"`) stops the running bake, probe fit, probe check or lighting fit whoever started it, as the job strip's Cancel does; `cancelled` says whether one was running.
- `bake.keep {id|ids, on}` is Keep original bake: a pinned static prop keeps its lighting through selective rebakes.

## As an agent
- Run `bake_preview` to show the user the look; `bake_final` before you hand a map over.
- `bake_final` with `"only":"selected"|"new"|"out_of_date"` is the Bake menu's "... objects only" bake: it re-lights
  those objects (the current selection, objects with no lighting yet, or the ones hatched out of date: added, moved
  or edited; a moved object is out of date, not new) and keeps the rest. A light, sun, environment or material edit
  hatches nothing: only a full `bake_final` brings every object up to it. `new` with nothing new is refused with E_NOTHING_NEW, which says how
  many objects are out of date.
- `"volume_lights":true|false` on `bake_preview` or `bake_final` sets the project's "Include volumetric lights in bake"
  (saved with the project, default off) before it bakes: the light-shaft volumes then light the surfaces around them.
- `"quality":"draft"|"normal"|"high"|"ultra"` on `bake_final` sets the project's lighting quality before it bakes; without it the user's choice stays. Another quality than the project's asks the user first: `E_NEEDS_USER`, then send it again when `{"k":"asked"}` says done.
- After lighting work, say that lighting is stale until baked.

## Worked example: warmer, brighter light, then preview, 2 calls
Call 1 (the light's `l:<handle>` from a `scene` find):
```json
ec_edit {"label":"Warm light","ops":[
  {"op":"light.set","id":"l:<light handle from find>","fields":{"Colour":[1,0.92,0.8],"Brightness":3}}]}
```
Call 2: `ec_job {"op":"start","kind":"bake_preview"}`, then one `status` check later.
